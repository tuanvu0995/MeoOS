//! A song file as `songfile` reads it.

use songfile::{Error, Song, Source};

use meokit::fs::{File, Mode, Seek};

pub struct FileSource {
    file: File,
    size: u64,
    pos: u64,
}

impl FileSource {
    pub fn open(path: &str) -> Option<FileSource> {
        let mut file = File::open(path, Mode::Read).ok()?;
        let size = file.seek(Seek::End(0)).ok()?;
        file.seek(Seek::Start(0)).ok()?;
        Some(FileSource { file, size, pos: 0 })
    }
}

impl Source for FileSource {
    fn size(&self) -> u64 {
        self.size
    }

    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        if pos != self.pos {
            self.pos = self.file.seek(Seek::Start(pos)).map_err(|_| Error::Io)?;
        }
        let n = self.file.read(buf).map_err(|_| Error::Io)?;
        self.pos += n as u64;
        Ok(n)
    }
}

/// Opens a song for playing.
pub fn open_song(path: &str) -> Result<Song, Error> {
    Song::open(FileSource::open(path).ok_or(Error::Io)?)
}
