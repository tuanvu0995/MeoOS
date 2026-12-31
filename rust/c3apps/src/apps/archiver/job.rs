//! An extraction or a compression of the app, run a slice at a time, and what to tell the user at its end.

use super::listing;
use crate::arcfs::{self, Disk, Input};
use crate::arcpath;
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use archive::{Compress, CompressOptions, Error, Extract, ExtractOptions, Format, Place, Progress, Reader};
use meokit::sys;

/// A message the user has to see.
pub struct Report {
    pub title: String,
    pub message: String,
}

enum Work {
    Extract(Box<Extract<'static, Disk>>),
    Compress(Box<Compress<Disk>>),
}

pub struct Job {
    /// `Extracting photos.zip`.
    pub title: String,
    /// What the job is about, for the messages.
    name: String,
    work: Work,
    disk: Disk,
}

/// An error as a sentence of a dialog.
pub fn sentence(error: &Error) -> String {
    let text = match error {
        Error::Damaged(_) => "The archive is damaged.",
        Error::NoSpace | Error::Io(-28) => "Not enough free space.",
        Error::NotArchive => "This is not an archive.",
        Error::Encrypted => "The archive is encrypted.",
        Error::Unsupported(_) => "This archive is not supported.",
        Error::TooMany(_) => "There are too many entries.",
        error => return format!("{}.", arcfs::reason(error)),
    };
    String::from(text)
}

fn failed(verb: &str, name: &str, message: String) -> Report {
    Report { title: format!("Could not {verb} {name}"), message }
}

/// Opens the archive at the absolute `path`.
pub fn open(path: &str) -> Result<Reader<'static>, Error> {
    Reader::open(Box::new(Input::file(path)?), arcpath::name_of(path))
}

/// Removes what earlier processes, now gone, left in `folder` when they were ended in the middle of a job.
fn clean(folder: &str) {
    let Ok(entries) = meokit::fs::read_dir(folder) else { return };
    let mut alive: Option<Vec<u32>> = None;
    for entry in entries {
        let tag = entry.name.strip_prefix(".extract-").or_else(|| entry.name.strip_prefix(".compress-"));
        let Some(Ok(tag)) = tag.map(str::parse::<u32>) else { continue };
        // without the list of processes nothing can be known to be unused
        let alive = alive.get_or_insert_with(super::processes);
        if !alive.is_empty() && !alive.contains(&tag) {
            let _ = meokit::fs::remove_all(&meokit::fs::join(folder, &entry.name));
        }
    }
}

impl Job {
    /// Extracts the archive at `path` into the folder it lies in; `within` and `only` take a part of it.
    pub fn extract(path: &str, within: &str, only: Vec<String>) -> Result<Job, Report> {
        let name = String::from(arcpath::name_of(path));
        // where the chosen archive and its folder really are: a link must not pass the system folder test, and
        // what is unpacked goes only through real folders
        let path = &arcfs::real_folder(path);
        let folder = arcpath::folder_of(path);
        if arcpath::in_system_folder(folder) {
            return Err(failed("extract", &name, String::from("The folder belongs to the system.")));
        }
        let reader = open(path).map_err(|e| failed("extract", &name, sentence(&e)))?;
        clean(folder);
        let tag = arcfs::process_id();
        let options = ExtractOptions {
            place: Place::Tidy,
            tag,
            max_bytes: arcfs::room(),
            max_name: arcfs::MAX_NAME,
            within: String::from(within),
            only,
            ..Default::default()
        };
        let work = Work::Extract(Box::new(Extract::new(reader, folder, &name, options)));
        Ok(Job { title: format!("Extracting {name}"), name, work, disk: Disk::new(true, tag) })
    }

    /// Compresses the files and folders at `paths`, which lie in one folder, into an archive beside them.
    pub fn compress(paths: &[String]) -> Result<Job, Report> {
        let names: Vec<String> = paths.iter().map(|p| String::from(arcpath::name_of(p))).collect();
        let name = match &names[..] {
            [one] => one.clone(),
            _ => listing::counted(names.len() as u64, "item"),
        };
        let folder = paths.first().map_or("/", |p| arcpath::folder_of(p));
        if paths.iter().any(|p| arcpath::folder_of(p) != folder) {
            return Err(failed("compress", &name, String::from("The items are in different folders.")));
        }
        for path in paths {
            if !matches!(arcfs::stat(path), Ok(Some(_))) {
                return Err(failed("compress", &name, String::from("No such file or directory.")));
            }
        }
        let folder = &arcfs::real_folder(folder);
        clean(folder);
        let tag = arcfs::process_id();
        let options = CompressOptions { format: Format::Zip, tag, max_name: arcfs::MAX_NAME };
        let work = Work::Compress(Box::new(Compress::new(folder, &names, &listing::archive_name(&names), options)));
        Ok(Job { title: format!("Compressing {name}"), name, work, disk: Disk::new(false, tag) })
    }

    fn progress(&self) -> Progress {
        match &self.work {
            Work::Extract(job) => job.progress(),
            Work::Compress(job) => job.progress(),
        }
    }

    pub fn percent(&self) -> i32 {
        self.progress().percent().unwrap_or(0) as i32
    }

    /// `128 of 342`, or the number so far when the archive does not say how many there are.
    pub fn count(&self) -> String {
        let p = self.progress();
        match p.total_entries {
            Some(total) => format!("{} of {total}", p.entries.min(total)),
            None => listing::counted(p.entries, "item"),
        }
    }

    pub fn cancel(&mut self) {
        let _ = match &mut self.work {
            Work::Extract(job) => job.cancel(&mut self.disk),
            Work::Compress(job) => job.cancel(&mut self.disk),
        };
    }

    /// Works for about `ms` milliseconds. `Some` when the job is over, with the message it ends with, if any.
    pub fn run(&mut self, ms: u32) -> Option<Option<Report>> {
        let start = sys::now_ms();
        loop {
            let step = match &mut self.work {
                Work::Extract(job) => job.step(&mut self.disk),
                Work::Compress(job) => job.step(&mut self.disk),
            };
            match step {
                Ok(true) => return Some(self.report()),
                Ok(false) if sys::now_ms().wrapping_sub(start) >= ms => return None,
                Ok(false) => {}
                Err(e) => {
                    let message = if self.disk.refused {
                        String::from("The folder belongs to the system.")
                    } else {
                        sentence(&e)
                    };
                    return Some(Some(failed(self.verb(), &self.name, message)));
                }
            }
        }
    }

    fn verb(&self) -> &'static str {
        match self.work {
            Work::Extract(_) => "extract",
            Work::Compress(_) => "compress",
        }
    }

    /// What a finished job still has to say.
    fn report(&self) -> Option<Report> {
        let (title, count, one, many) = match &self.work {
            Work::Extract(job) => ("Extracted", job.skipped_count(), "unsafe item was", "unsafe items were"),
            Work::Compress(job) => ("Compressed", job.left_out(), "special file was", "special files were"),
        };
        (count > 0).then(|| Report {
            title: format!("{title} {}", self.name),
            message: format!("{count} {} skipped.", if count == 1 { one } else { many }),
        })
    }
}
