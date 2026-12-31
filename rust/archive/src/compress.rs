//! Compresses files and folders into a new archive, one step at a time.

use crate::fs::{free_path, Fs};
use crate::io::{Error, Result, Sink, CHUNK};
use crate::name::join;
use crate::walk::{CompressSource, Item, Walk};
use crate::writer::{Format, Writer};
use crate::{Entry, Kind, Progress};
use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

#[derive(Clone, Debug)]
pub struct CompressOptions {
    pub format: Format,
    /// Makes the hidden name unique, such as the process id.
    pub tag: u32,
    /// The longest file name the file system takes, in bytes.
    pub max_name: usize,
}

/// Measures the input first, so that progress has a total, then writes. `new` writes to a hidden file next to the
/// result and renames it at the end; `to_sink` writes into a sink of the caller. Links and devices are left out and
/// counted.
pub struct Compress<F: Fs> {
    options: CompressOptions,
    sources: Vec<CompressSource>,
    target: Target,
    /// Files never taken: the archive being written may lie in a folder that is being compressed.
    excluded: Vec<String>,
    current: String,
    state: State<F::File>,
    writer: Writer,
    buf: Vec<u8>,
    progress: Progress,
    total_bytes: u64,
    total_entries: u64,
    left_out: u64,
}

enum State<File> {
    Start,
    Measuring(Walk),
    /// `input` is the file being read, and how much of it is left.
    Writing {
        walk: Walk,
        out: Out<File>,
        input: Option<(File, u64)>,
    },
    Done(String),
    Stopped,
}

enum Target {
    /// A new file in `dir`, built under the hidden name `temp`.
    Beside { dir: String, name: String, temp: String },
    /// Taken when the writing starts.
    Sink(Option<Box<dyn Sink>>),
}

enum Out<File> {
    File(File),
    Sink(Box<dyn Sink>),
}

impl<File> Out<File> {
    /// Runs `write` with the place the archive's bytes go.
    fn with<F: Fs<File = File>>(&mut self, fs: &mut F, write: impl FnOnce(&mut dyn Sink) -> Result<()>) -> Result<()> {
        match self {
            Out::File(file) => write(&mut FileSink { fs, file }),
            Out::Sink(sink) => write(sink.as_mut()),
        }
    }
}

/// A file as a sink.
struct FileSink<'a, F: Fs> {
    fs: &'a mut F,
    file: &'a mut F::File,
}

impl<F: Fs> Sink for FileSink<'_, F> {
    fn write_all(&mut self, data: &[u8]) -> Result<()> {
        if data.is_empty() {
            Ok(())
        } else {
            self.fs.write_all(self.file, data)
        }
    }
    fn patch(&mut self, pos: u64, data: &[u8]) -> Result<()> {
        self.fs.patch(self.file, pos, data)
    }
}

impl<F: Fs> Compress<F> {
    /// Compresses the `names` in `dir` into `dir`/`archive_name`; a name that is taken gets a number.
    pub fn new(dir: &str, names: &[String], archive_name: &str, options: CompressOptions) -> Self {
        let sources: Vec<CompressSource> = names.iter().map(|n| (join(dir, n), n.clone())).collect();
        let temp = join(dir, &format!(".compress-{}", options.tag));
        let target = Target::Beside { dir: String::from(dir), name: String::from(archive_name), temp: temp.clone() };
        Self::start(sources, target, vec![temp], options)
    }

    /// Compresses `sources` into `sink`; `excluded` names files to leave out, such as the archive being written.
    /// The result is then an empty string. A zip file needs a sink that can `patch`.
    pub fn to_sink(
        sources: &[CompressSource],
        sink: Box<dyn Sink>,
        excluded: Vec<String>,
        options: CompressOptions,
    ) -> Self {
        Self::start(sources.to_vec(), Target::Sink(Some(sink)), excluded, options)
    }

    fn start(sources: Vec<CompressSource>, target: Target, excluded: Vec<String>, options: CompressOptions) -> Self {
        Compress {
            sources,
            target,
            excluded,
            current: String::new(),
            state: State::Start,
            writer: Writer::new(options.format),
            options,
            buf: vec![0; CHUNK],
            progress: Progress::default(),
            total_bytes: 0,
            total_entries: 0,
            left_out: 0,
        }
    }

    /// Does a small piece of work; true when finished. After an error everything unfinished has been removed.
    pub fn step(&mut self, fs: &mut F) -> Result<bool> {
        let result = self.advance(fs);
        if result.is_err() {
            // the first error is the one worth reporting
            let _ = self.cancel(fs);
        }
        result
    }

    /// Stops and removes the unfinished archive.
    pub fn cancel(&mut self, fs: &mut F) -> Result<()> {
        match core::mem::replace(&mut self.state, State::Stopped) {
            State::Done(path) => self.state = State::Done(path),
            State::Writing { out, input, .. } => {
                drop((out, input));
                if let Target::Beside { temp, .. } = &self.target {
                    return fs.remove_all(temp);
                }
            }
            _ => {}
        }
        Ok(())
    }

    /// The path of the archive, when finished.
    pub fn result(&self) -> Option<&str> {
        match &self.state {
            State::Done(path) => Some(path),
            _ => None,
        }
    }

    /// The totals are `None` until the input has been measured.
    pub fn progress(&self) -> Progress {
        self.progress
    }

    /// The name in the archive of the entry that was started last.
    pub fn current(&self) -> &str {
        &self.current
    }

    /// How many links, devices and other special files were left out.
    pub fn left_out(&self) -> u64 {
        self.left_out
    }

    fn advance(&mut self, fs: &mut F) -> Result<bool> {
        match &mut self.state {
            State::Done(_) | State::Stopped => return Ok(true),
            State::Start => self.state = State::Measuring(Walk::new(&self.sources)),
            State::Measuring(walk) => match walk.next(fs)? {
                Some(item) if matches!(item.info.kind, Kind::File | Kind::Dir) => {
                    self.total_entries += 1;
                    if item.info.kind == Kind::File {
                        self.total_bytes += item.info.size;
                    }
                }
                Some(_) => self.left_out += 1,
                None => {
                    self.progress.total_bytes = Some(self.total_bytes);
                    self.progress.total_entries = Some(self.total_entries);
                    let out = match &mut self.target {
                        Target::Beside { temp, .. } => Out::File(fs.create(temp, false)?),
                        Target::Sink(sink) => Out::Sink(sink.take().ok_or(Error::Changed)?),
                    };
                    self.state = State::Writing { walk: Walk::new(&self.sources), out, input: None };
                }
            },
            State::Writing { input: Some(_), .. } => self.copy(fs)?,
            State::Writing { walk, .. } => match walk.next(fs)? {
                Some(item) => self.entry(fs, item)?,
                None => self.finish(fs)?,
            },
        }
        Ok(matches!(self.state, State::Done(_)))
    }

    fn entry(&mut self, fs: &mut F, item: Item) -> Result<()> {
        let State::Writing { out, input, .. } = &mut self.state else { return Ok(()) };
        // an empty name is the folder whose contents are taken
        if !matches!(item.info.kind, Kind::File | Kind::Dir)
            || item.name.is_empty()
            || self.excluded.contains(&item.path)
        {
            return Ok(());
        }
        let entry = Entry {
            name: item.name,
            kind: item.info.kind,
            size: Some(item.info.size),
            mtime: item.info.mtime,
            executable: item.info.executable,
            encrypted: false,
        };
        if entry.kind == Kind::File {
            *input = Some((fs.open(&item.path)?, item.info.size));
        }
        self.current.clone_from(&entry.name);
        out.with(fs, |sink| self.writer.begin(&entry, sink))?;
        self.progress.entries += 1;
        if entry.kind == Kind::Dir {
            out.with(fs, |sink| self.writer.end(sink))?;
        }
        Ok(())
    }

    /// Copies a piece of the current file. Exactly the size seen before is taken: a log that keeps growing must not
    /// keep the job going.
    fn copy(&mut self, fs: &mut F) -> Result<()> {
        let State::Writing { out, input, .. } = &mut self.state else { return Ok(()) };
        let Some((file, left)) = input else { return Ok(()) };
        if *left == 0 {
            *input = None;
            return out.with(fs, |sink| self.writer.end(sink));
        }
        let want = (self.buf.len() as u64).min(*left) as usize;
        let n = fs.read(file, &mut self.buf[..want])?;
        if n == 0 {
            return Err(Error::Changed);
        }
        *left -= n as u64;
        self.progress.bytes += n as u64;
        let data = &self.buf[..n];
        out.with(fs, |sink| self.writer.data(data, sink))
    }

    fn finish(&mut self, fs: &mut F) -> Result<()> {
        let State::Writing { out, .. } = &mut self.state else { return Ok(()) };
        out.with(fs, |sink| self.writer.finish(sink))?;
        let to = match &self.target {
            Target::Beside { dir, name, temp } => {
                let to = free_path(fs, dir, name, false, self.options.max_name)?;
                fs.rename(temp, &to)?;
                to
            }
            Target::Sink(_) => String::new(),
        };
        self.state = State::Done(to);
        Ok(())
    }
}
