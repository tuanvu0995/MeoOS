//! The library as a host program, for tools/archive-test.py. It is not a tool for daily use.
//!
//! arc list ARCHIVE | arc extract ARCHIVE DEST [merge] | arc compress DIR zip|tar|tgz NAME ITEM...

use archive::*;
use std::fs::{self, File, OpenOptions};
use std::io::{ErrorKind, Read, Seek, SeekFrom, Write};
use std::os::unix::fs::{DirBuilderExt, FileExt, MetadataExt, OpenOptionsExt};
use std::path::Path;

struct Host;
struct HostSource(File, u64);

fn code(e: std::io::Error) -> Error {
    match e.kind() {
        ErrorKind::AlreadyExists => Error::Exists,
        _ => Error::Io(-e.raw_os_error().unwrap_or(5)),
    }
}

impl Source for HostSource {
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize> {
        FileExt::read_at(&self.0, buf, pos).map_err(code)
    }
    fn size(&self) -> Option<u64> {
        Some(self.1)
    }
}

fn info(path: &Path) -> std::io::Result<FileInfo> {
    let m = fs::symlink_metadata(path)?;
    let kind = match m.file_type() {
        t if t.is_dir() => Kind::Dir,
        t if t.is_file() => Kind::File,
        t if t.is_symlink() => Kind::Link,
        _ => Kind::Other,
    };
    let name = path.file_name().unwrap_or_default().to_string_lossy().into_owned();
    Ok(FileInfo { name, kind, size: m.len(), executable: m.mode() & 0o111 != 0, mtime: Some(m.mtime()) })
}

impl Fs for Host {
    type File = File;
    fn stat(&mut self, path: &str) -> Result<Option<FileInfo>> {
        match info(Path::new(path)) {
            Err(e) if e.kind() == ErrorKind::NotFound => Ok(None),
            other => other.map(Some).map_err(code),
        }
    }
    fn read_dir(&mut self, path: &str) -> Result<Vec<FileInfo>> {
        fs::read_dir(path).map_err(code)?.map(|e| info(&e?.path())).collect::<std::io::Result<_>>().map_err(code)
    }
    fn open(&mut self, path: &str) -> Result<File> {
        File::open(path).map_err(code)
    }
    fn read(&mut self, file: &mut File, buf: &mut [u8]) -> Result<usize> {
        file.read(buf).map_err(code)
    }
    fn create(&mut self, path: &str, executable: bool) -> Result<File> {
        let mode = if executable { 0o755 } else { 0o644 };
        OpenOptions::new().write(true).create_new(true).mode(mode).open(path).map_err(code)
    }
    fn write_all(&mut self, file: &mut File, data: &[u8]) -> Result<()> {
        file.write_all(data).map_err(code)
    }
    fn patch(&mut self, file: &mut File, pos: u64, data: &[u8]) -> Result<()> {
        file.write_all_at(data, pos).and_then(|_| file.seek(SeekFrom::End(0))).map(|_| ()).map_err(code)
    }
    fn create_dir(&mut self, path: &str) -> Result<()> {
        fs::DirBuilder::new().mode(0o755).create(path).map_err(code)
    }
    fn rename(&mut self, from: &str, to: &str) -> Result<()> {
        fs::rename(from, to).map_err(code)
    }
    fn remove_all(&mut self, path: &str) -> Result<()> {
        let result = match fs::symlink_metadata(path) {
            Ok(m) if m.is_dir() => fs::remove_dir_all(path),
            Ok(_) => fs::remove_file(path),
            Err(e) => Err(e),
        };
        result.or_else(|e| if e.kind() == ErrorKind::NotFound { Ok(()) } else { Err(code(e)) })
    }
}

fn reader(path: &str) -> Result<(Reader<'static>, String)> {
    let file = File::open(path).map_err(code)?;
    let size = file.metadata().map_err(code)?.len();
    let name = Path::new(path).file_name().unwrap_or_default().to_string_lossy().into_owned();
    Ok((Reader::open(Box::new(HostSource(file, size)), &name)?, name))
}

fn run(args: &[&str]) -> Result<()> {
    match args {
        ["list", archive] => {
            let mut r = reader(archive)?.0;
            while let Some(e) = r.next_entry()? {
                let size = e.size.map_or("-".into(), |s| s.to_string());
                println!("{:?}\t{size}\t{}\t{}\t{}", e.kind, e.mtime.unwrap_or(0), e.executable, e.name);
            }
        }
        ["extract", archive, dest, rest @ ..] => {
            let place = if rest.is_empty() { Place::Tidy } else { Place::Merge { overwrite: true } };
            let (reader, name) = reader(archive)?;
            let mut job = Extract::new(
                reader,
                dest,
                &name,
                ExtractOptions { place, tag: std::process::id(), ..Default::default() },
            );
            while !job.step(&mut Host)? {}
            for (name, why) in job.skipped() {
                eprintln!("skipped: {name:?}: {why:?}");
            }
            println!("{}", job.result().unwrap_or_default());
        }
        ["compress", dir, format, name, items @ ..] => {
            let format = match *format {
                "zip" => Format::Zip,
                "tar" => Format::Tar,
                _ => Format::TarGz,
            };
            let items: Vec<String> = items.iter().map(|s| s.to_string()).collect();
            let options = CompressOptions { format, tag: std::process::id(), max_name: MAX_NAME };
            let mut job = Compress::new(dir, &items, name, options);
            while !job.step(&mut Host)? {}
            println!("{}", job.result().unwrap_or_default());
        }
        _ => {
            eprintln!("usage: see the top of examples/arc.rs");
            std::process::exit(2);
        }
    }
    Ok(())
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if let Err(e) = run(&args.iter().map(|a| a.as_str()).collect::<Vec<_>>()) {
        eprintln!("arc: {e:?}");
        std::process::exit(1);
    }
}
