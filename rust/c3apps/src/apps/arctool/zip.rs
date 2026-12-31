//! zip and unzip, and the extraction they share with tar.

use super::args::{Unzip, Zip};
use super::Tool;
use crate::arcfs::{self, Disk, Fd, Input};
use crate::arcpath;
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use archive::{Error, Extract, ExtractOptions, Format, Kind, Place, Reader, Unsafe};

pub(super) fn zip(tool: &mut Tool, args: Zip) {
    let mut file = args.archive.clone();
    if !arcpath::name_of(&file).contains('.') {
        file.push_str(".zip");
    }
    let path = tool.absolute(&file);
    match arcfs::stat(&path) {
        Ok(None) => {}
        // an archive is never added to, and replacing one would lose what is in it
        Ok(Some(_)) => return tool.fail(&file, "exists already"),
        Err(e) => return tool.error(&file, &e),
    }
    let cwd = tool.cwd.clone();
    let mut sources = tool.sources(&cwd, &args.files);
    if !args.recurse {
        sources.retain(|(path, _)| {
            let is_dir = matches!(arcfs::stat(path), Ok(Some(info)) if info.kind == Kind::Dir);
            if is_dir {
                tool.fail(path, "is a directory (use -r)");
            }
            !is_dir
        });
    }
    if sources.is_empty() {
        return;
    }
    tool.replace(&path, |tool, sink, temp| {
        let excluded = vec![String::from(temp), path.clone()];
        tool.compress(Format::Zip, &sources, sink, excluded, &file, |_| {})
    });
}

pub(super) fn unzip(tool: &mut Tool, args: Unzip) {
    let path = tool.absolute(&args.archive);
    let reader = Input::file(&path).and_then(|input| Reader::open(Box::new(input), arcpath::name_of(&path)));
    let reader = match reader {
        Ok(reader) => reader,
        Err(e) => return tool.error(&args.archive, &e),
    };
    if args.list {
        return list(tool, reader, &args.archive);
    }
    let dir = arcfs::real_folder(&tool.absolute(args.dir.as_deref().unwrap_or(".")));
    match arcfs::stat(&dir) {
        Ok(Some(info)) if info.kind == Kind::Dir => {}
        Ok(None) if !arcpath::is_protected(&dir) => {
            if let Err(e) = meokit::fs::create_dir(&dir) {
                return tool.error(&dir, &Error::Io(e.0));
            }
        }
        Ok(None) => return tool.fail(&dir, "cannot extract into a system folder"),
        Ok(Some(_)) => return tool.fail(&dir, "Not a directory"),
        Err(e) => return tool.error(&dir, &e),
    }
    extract_into(tool, reader, &dir, &args.archive, args.overwrite, |_| {});
}

fn list(tool: &mut Tool, mut reader: Reader, label: &str) {
    let mut out = Fd::stdout();
    let (mut count, mut total) = (0u64, 0u64);
    let listed: Result<(), Error> = (|| {
        out.write_all(b"      Size  Name\n")?;
        while let Some(entry) = reader.next_entry()? {
            let size = entry.size.unwrap_or(0);
            count += 1;
            total = total.saturating_add(size);
            out.write_all(format!("{size:>10}  {}\n", entry.name).as_bytes())?;
        }
        out.write_all(format!("{total:>10}  {count} entries\n").as_bytes())
    })();
    if let Err(e) = listed {
        tool.error(label, &e);
    }
}

/// Extracts everything into `dir`, which exists, and reports what was left out. `taken` sees every entry's name.
/// False when the job ended early.
pub(super) fn extract_into(
    tool: &mut Tool,
    reader: Reader,
    dir: &str,
    label: &str,
    overwrite: bool,
    mut taken: impl FnMut(&str),
) -> bool {
    if arcpath::in_system_folder(dir) {
        tool.fail(dir, "cannot extract into a system folder");
        return false;
    }
    let options = ExtractOptions {
        place: Place::Merge { overwrite },
        tag: tool.tag,
        max_bytes: arcfs::room(),
        max_name: arcfs::MAX_NAME,
        ..Default::default()
    };
    let mut job = Extract::new(reader, dir, arcpath::name_of(label), options);
    let mut disk = Disk::new(true, tool.tag);
    let mut entries = 0;
    loop {
        let finished = match job.step(&mut disk) {
            Ok(finished) => finished,
            Err(e) => {
                match &disk.failed {
                    Some(path) if disk.refused => tool.fail(path, "cannot extract into a system folder"),
                    Some(path) => tool.error(path, &e),
                    None => tool.error(label, &e),
                }
                return false;
            }
        };
        if job.progress().entries != entries {
            entries = job.progress().entries;
            taken(job.current());
        }
        if finished {
            break;
        }
    }
    for (name, why) in job.skipped() {
        let reason = match why {
            Unsafe::Duplicate if !overwrite => "exists, not replaced (use -o)",
            why => arcfs::skip_reason(*why),
        };
        tool.fail(name, reason);
    }
    let unlisted = job.skipped_count() - job.skipped().len() as u64;
    if unlisted > 0 {
        tool.fail(label, &format!("{unlisted} more entries left out"));
    }
    true
}
