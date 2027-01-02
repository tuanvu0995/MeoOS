//! The archive commands: tar, gzip, gunzip, zcat, zip and unzip are one program that looks at the name it was
//! called by. All format code is in rust/archive; here are command lines, files and messages.
//! See docs/system/archive-commands.md.

mod args;
mod gzip;
mod tar;
mod zip;

use crate::arcfs::{self, Disk, Fd};
use crate::arcpath;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use archive::{CompressOptions, CompressSource, Error, Format};

const OK: i32 = 0;
const FAILURE: i32 = 1;
const USAGE: i32 = 2;

/// Why writing a new file failed: an error to report, or `None` when the message has been printed already.
type Failure = Option<Error>;

/// What every command needs: its name for messages, the folder it runs in and the tag of its hidden files.
struct Tool {
    name: String,
    cwd: String,
    tag: u32,
    status: i32,
}

impl Tool {
    /// Reports `name: path: reason` on the error stream and remembers the failure.
    fn fail(&mut self, path: &str, reason: &str) {
        let line = format!("{}: {path}: {reason}\n", self.name);
        let _ = Fd::stderr().write_all(line.as_bytes());
        self.status = FAILURE;
    }

    fn error(&mut self, path: &str, error: &Error) {
        self.fail(path, &arcfs::reason(error));
    }

    fn absolute(&self, path: &str) -> String {
        arcpath::absolute(&self.cwd, path)
    }

    /// The hidden file in which a new file at `path` is built.
    fn temporary(&self, path: &str) -> String {
        meokit::fs::join(arcpath::folder_of(path), &format!(".compress-{}", self.tag))
    }

    /// Writes the file at `path` through `write`: into a hidden file first, renamed when complete. On an error
    /// nothing is left and the message has been printed.
    fn replace(&mut self, path: &str, write: impl FnOnce(&mut Tool, Fd, &str) -> Result<(), Failure>) -> bool {
        let temp = self.temporary(path);
        let _ = meokit::fs::remove(&temp);      // a left over one, or a link put there: itself
        let done = Fd::create(&temp)
            .map_err(Some)
            .and_then(|file| write(self, file, &temp))
            .and_then(|()| meokit::fs::rename(&temp, path).map_err(|e| Some(Error::Io(e.0))));
        match done {
            Ok(()) => true,
            Err(e) => {
                let _ = meokit::fs::remove(&temp);
                if let Some(e) = e {
                    self.error(path, &e);
                }
                false
            }
        }
    }

    /// The files and folders named on a command line, with the names they get in the archive. Missing ones are
    /// reported and left out.
    fn sources(&mut self, base: &str, names: &[String]) -> Vec<CompressSource> {
        let mut out = Vec::new();
        for name in names {
            let path = arcpath::absolute(base, name);
            match arcfs::stat(&path) {
                Ok(Some(_)) => out.push((path, arcpath::stored_name(name))),
                Ok(None) => self.fail(name, "No such file or directory"),
                Err(e) => self.error(name, &e),
            }
        }
        out
    }

    /// Compresses `sources` into `sink`; `excluded` is left out. `added` sees every name as it is started.
    /// Errors are reported against the file at fault, else against `target`.
    #[allow(clippy::too_many_arguments)]
    fn compress(
        &mut self,
        format: Format,
        sources: &[CompressSource],
        sink: Fd,
        excluded: Vec<String>,
        target: &str,
        mut added: impl FnMut(&str),
    ) -> Result<(), Failure> {
        let options = CompressOptions { format, tag: self.tag, max_name: arcfs::MAX_NAME };
        let mut job = archive::Compress::to_sink(sources, alloc::boxed::Box::new(sink), excluded, options);
        let mut disk = Disk::new(false, self.tag);
        let mut entries = 0;
        loop {
            let finished = match job.step(&mut disk) {
                Ok(finished) => finished,
                Err(e) => {
                    self.error(disk.failed.as_deref().unwrap_or(target), &e);
                    return Err(None);
                }
            };
            if job.progress().entries != entries {
                entries = job.progress().entries;
                added(job.current());
            }
            if finished {
                break;
            }
        }
        if job.left_out() > 0 {
            self.fail(target, &format!("{} links or special files left out", job.left_out()));
        }
        Ok(())
    }
}

/// Runs the command `args[0]` names; the exit status.
pub fn main(args: &[String]) -> i32 {
    let name = args.first().map_or("", |a| arcpath::name_of(a));
    let rest = args.get(1..).unwrap_or(&[]);
    let mut tool = Tool { name: String::from(name), cwd: arcfs::current_dir(), tag: arcfs::process_id(), status: OK };
    let (parsed, usage) = match name {
        "tar" => (args::tar(rest).map(|a| tar::run(&mut tool, a)), "tar -c|-x|-t [-vz] [-f file] [-C dir] [file...]"),
        "gzip" => (args::gzip(name, rest).map(|a| gzip::run(&mut tool, a)), "gzip [-cdfk] [file...]"),
        "gunzip" => (args::gzip(name, rest).map(|a| gzip::run(&mut tool, a)), "gunzip [-cfk] [file.gz...]"),
        "zcat" => (args::gzip(name, rest).map(|a| gzip::run(&mut tool, a)), "zcat [file.gz...]"),
        "zip" => (args::zip(rest).map(|a| zip::zip(&mut tool, a)), "zip [-r] archive.zip file..."),
        "unzip" => (args::unzip(rest).map(|a| zip::unzip(&mut tool, a)), "unzip [-l] [-o] [-d dir] archive.zip"),
        _ => (Err(args::Usage), "tar | gzip | gunzip | zcat | zip | unzip"),
    };
    if parsed.is_err() {
        let _ = Fd::stderr().write_all(format!("usage: {usage}\n").as_bytes());
        return USAGE;
    }
    tool.status
}
