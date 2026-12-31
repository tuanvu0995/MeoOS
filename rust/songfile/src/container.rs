//! Songs in a container: packets of `c3container` through the decoders of `audiodec`.
use alloc::boxed::Box;
use alloc::vec::Vec;

use audiodec::{Chunk, Codec, Decoder, Error, Info, Tags, OUT_CHANNELS};
use c3container::{AudioInfo, Kind, Packet, Reader, Track};

use crate::source::{from_container, Random, Source};
use crate::tags::from_mp4;

/// Damaged packets in a row after which a file is given up.
const MAX_BAD_PACKETS: u32 = 100;

fn codec(track: &Track) -> Option<Codec> {
    use c3container::Codec as C;
    match track.codec {
        C::Aac => Some(Codec::Aac),
        C::Mp3 => Some(Codec::Mp3),
        C::Opus => Some(Codec::Opus),
        C::Vorbis => Some(Codec::Vorbis),
        C::Flac => Some(Codec::Flac),
        _ => None,
    }
}

/// The first sound track that can be decoded.
fn song_track(tracks: &[Track]) -> Result<(usize, Codec, AudioInfo), Error> {
    let usable = |(i, t): (usize, &Track)| match t.kind {
        Kind::Audio(info) if !t.encrypted => Some((i, codec(t)?, info)),
        _ => None,
    };
    tracks.iter().enumerate().find_map(usable).ok_or(Error::Unsupported)
}

/// Microseconds to frames, to the nearest.
fn frames(micros: i64, rate: u32) -> i64 {
    let v = i128::from(micros) * i128::from(rate) + 500_000;
    v.div_euclid(1_000_000) as i64
}

fn length<S: c3container::Source>(reader: &Reader<S>, rate: u32) -> Option<u64> {
    reader
        .duration()
        .map(|d| frames(d, rate))
        .filter(|&n| n > 0)
        .map(|n| n as u64)
}

pub(crate) fn describe(source: impl Source) -> Result<(Info, Tags), Error> {
    let reader = Reader::open(Random(source)).map_err(from_container)?;
    let (_, codec, audio) = song_track(reader.tracks())?;
    let rate = if codec == Codec::Opus { 48_000 } else { audio.rate };
    if rate == 0 || audio.channels == 0 {
        return Err(Error::Damaged);
    }
    let info = Info {
        codec,
        rate,
        channels: audio.channels.into(),
        frames: length(&reader, rate),
    };
    Ok((info, from_mp4(reader.mp4_tags())))
}

pub(crate) struct ContainerSong {
    reader: Reader<Random<Box<dyn Source>>>,
    decoder: Decoder,
    track: usize,
    /// Sound to decode ahead of a jump, in microseconds.
    preroll: i64,
    info: Info,
    packet: Packet,
    pcm: Vec<i16>,
    /// Frame number that follows the last packet. The container's times are rounded; counting is exact.
    expected: Option<i64>,
    /// Frames before this one are decoded and dropped.
    wanted: i64,
    at_end: bool,
}

impl Source for Box<dyn Source> {
    fn size(&self) -> u64 {
        (**self).size()
    }
    fn read_at(&mut self, pos: u64, buf: &mut [u8]) -> Result<usize, Error> {
        (**self).read_at(pos, buf)
    }
}

impl ContainerSong {
    pub fn open(source: impl Source + 'static) -> Result<ContainerSong, Error> {
        let source: Box<dyn Source> = Box::new(source);
        let mut reader = Reader::open(Random(source)).map_err(from_container)?;
        let (track, codec, audio) = song_track(reader.tracks())?;
        for i in (0..reader.tracks().len()).filter(|&i| i != track) {
            reader.enable(i, false);
        }
        let t = &reader.tracks()[track];
        let decoder = Decoder::open(codec, &t.config, audio.rate, audio.channels.into())?;
        let rate = decoder.rate();
        let settle = i64::from(decoder.preroll()) * 1_000_000 / i64::from(rate);
        Ok(ContainerSong {
            preroll: t.preroll.max(settle),
            info: Info {
                codec,
                rate,
                channels: decoder.channels(),
                frames: length(&reader, rate),
            },
            reader,
            decoder,
            track,
            packet: Packet::default(),
            pcm: Vec::new(),
            expected: None,
            wanted: 0,
            at_end: false,
        })
    }

    pub fn info(&self) -> &Info {
        &self.info
    }

    pub fn next_chunk(&mut self) -> Result<Option<Chunk<'_>>, Error> {
        let rate = self.info.rate;
        let mut bad = 0;
        loop {
            if self.at_end || !self.reader.read(&mut self.packet).map_err(from_container)? {
                return Ok(None);
            }
            if self.packet.track != self.track {
                continue;
            }
            self.pcm.clear();
            match self.decoder.decode(&self.packet.data, &mut self.pcm) {
                Ok(_) => bad = 0,
                Err(_) if bad < MAX_BAD_PACKETS => {
                    bad += 1;
                    // its length is not known, so the next packet has to go by its time
                    self.expected = None;
                    continue;
                }
                Err(e) => return Err(e),
            }
            let count = (self.pcm.len() / OUT_CHANNELS) as i64;
            let stated = frames(self.packet.time, rate);
            // Matroska rounds to whole milliseconds. A larger step is a gap in the file.
            let slack = i64::from(rate / 500);
            let first = match self.expected {
                Some(e) if e.abs_diff(stated) <= slack as u64 => e,
                _ => stated,
            };
            self.expected = Some(first.saturating_add(count));
            let end = count - frames(self.packet.trim_end, rate).clamp(0, count);
            let skip = self.wanted.saturating_sub(first).clamp(0, end);
            if skip < end {
                let samples = &self.pcm[skip as usize * OUT_CHANNELS..end as usize * OUT_CHANNELS];
                return Ok(Some(Chunk {
                    start: first.saturating_add(skip).max(0) as u64,
                    samples,
                }));
            }
        }
    }

    pub fn seek(&mut self, frame: u64) -> Result<(), Error> {
        self.at_end = self.info.frames.is_some_and(|n| frame >= n);
        if self.at_end {
            return Ok(());
        }
        let time = (i128::from(frame) * 1_000_000 / i128::from(self.info.rate)).min(i128::from(i64::MAX)) as i64;
        // below 0 are the packets that only prime the decoder
        self.reader.seek(time - self.preroll).map_err(from_container)?;
        self.decoder.flush();
        self.expected = None;
        self.wanted = i64::try_from(frame).unwrap_or(i64::MAX);
        Ok(())
    }
}
