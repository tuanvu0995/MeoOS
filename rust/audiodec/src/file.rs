//! Audio files: finding the format, decoding in order, jumping.
use alloc::boxed::Box;
use alloc::vec::Vec;

use c3std::io::{self, ErrorKind, SeekFrom};
use symphonia_core::codecs::audio::AudioCodecParameters;
use symphonia_core::formats::probe::{Hint, Probe};
use symphonia_core::formats::{FormatReader, SeekMode, SeekTo, Track, TrackType};
use symphonia_core::io::{MediaSource, MediaSourceStream};
use symphonia_core::packet::Packet;
use symphonia_core::units::Timestamp;

use crate::decoder::{codec_of, Decoder};
use crate::opus_head::{OpusHead, OPUS_RATE};
use crate::tags::Tags;
use crate::{Codec, Error, OUT_CHANNELS};

/// The kind that marks an error of a [`Source`]; Symphonia itself never uses it.
pub(crate) const SOURCE_FAILED: ErrorKind = ErrorKind::NotFound;
/// Damaged packets in a row after which a file is given up.
const MAX_BAD_PACKETS: u32 = 100;

/// Where the bytes of a file come from. An app implements it over its file API.
pub trait Source: Send + Sync {
    /// Reads at the current position. 0 means the end.
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, Error>;
    /// Moves to `pos` bytes from the start.
    fn seek(&mut self, pos: u64) -> Result<(), Error>;
    /// Size in bytes.
    fn len(&self) -> u64;
    fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

/// [`Source`] in the shape Symphonia wants.
struct Adapter<S> {
    source: S,
    pos: u64,
}

fn source_failed(_: Error) -> io::Error {
    io::Error::new(SOURCE_FAILED, "source failed")
}

impl<S: Source> io::Read for Adapter<S> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let n = self.source.read(buf).map_err(source_failed)?.min(buf.len());
        self.pos += n as u64;
        Ok(n)
    }
}

impl<S: Source> io::Seek for Adapter<S> {
    fn seek(&mut self, to: SeekFrom) -> io::Result<u64> {
        let pos = match to {
            SeekFrom::Start(n) => Some(n),
            SeekFrom::End(n) => self.source.len().checked_add_signed(n),
            SeekFrom::Current(n) => self.pos.checked_add_signed(n),
        };
        let pos = pos.ok_or(io::Error::new(ErrorKind::InvalidInput, "seek before the start"))?;
        self.source.seek(pos).map_err(source_failed)?;
        self.pos = pos;
        Ok(pos)
    }
}

impl<S: Source> MediaSource for Adapter<S> {
    fn is_seekable(&self) -> bool {
        true
    }

    fn byte_len(&self) -> Option<u64> {
        Some(self.source.len())
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Info {
    pub codec: Codec,
    /// Sample rate of the file and of the output.
    pub rate: u32,
    /// Channels in the file. The output has two.
    pub channels: u32,
    /// Length in frames, without encoder padding. An estimate for MP3 files without a Xing or VBRI header and
    /// unknown for some damaged files.
    pub frames: Option<u64>,
}

impl Info {
    pub fn duration_ms(&self) -> Option<u64> {
        self.frames
            .map(|f| (u128::from(f) * 1000 / u128::from(self.rate)) as u64)
    }
}

/// Decoded samples and their place in the file.
#[derive(Debug, PartialEq, Eq)]
pub struct Chunk<'a> {
    /// Frame number of the first sample.
    pub start: u64,
    /// Interleaved stereo.
    pub samples: &'a [i16],
}

/// An open audio file. Reading from its start to its end gives exactly the music: the silence that encoders add
/// at both ends is cut where the file says how much it is, so songs of one album join without a gap.
pub struct AudioFile {
    reader: Box<dyn FormatReader>,
    decoder: Decoder,
    track: u32,
    /// Frame number that Symphonia gives the first frame of the music. Its Ogg reader counts the pre-skip of
    /// Opus as music, for the other formats this is 0.
    origin: i64,
    info: Info,
    /// Output of the last packet.
    pcm: Vec<i16>,
    /// After a jump: frames before this one are decoded and dropped.
    wanted: i64,
    /// The last jump went to the end or behind it.
    at_end: bool,
}

/// Finds the format and reads the headers and tags.
fn reader<'s>(source: impl Source + 's) -> Result<Box<dyn FormatReader + 's>, Error> {
    let stream = MediaSourceStream::new(Box::new(Adapter { source, pos: 0 }), Default::default());
    let mut probe = Probe::default();
    probe.register_format::<symphonia_bundle_mp3::MpaReader>();
    probe.register_format::<symphonia_bundle_flac::FlacReader>();
    probe.register_format::<symphonia_format_ogg::OggReader>();
    probe.register_format::<symphonia_format_riff::WavReader>();
    probe.register_metadata::<symphonia_metadata::id3v1::Id3v1Reader>();
    probe.register_metadata::<symphonia_metadata::id3v2::Id3v2Reader>();
    probe.register_metadata::<symphonia_metadata::ape::ApeReader>();
    probe
        .probe(&Hint::new(), stream, Default::default(), Default::default())
        .map_err(|e| {
            // running out of data while looking for a known format means that there is none
            match Error::from(e) {
                Error::Io => Error::Io,
                _ => Error::Unsupported,
            }
        })
}

fn audio_track<'r>(reader: &'r (dyn FormatReader + '_)) -> Result<(&'r Track, &'r AudioCodecParameters), Error> {
    let track = reader.default_track(TrackType::Audio).ok_or(Error::Unsupported)?;
    let params = track
        .codec_params
        .as_ref()
        .and_then(|p| p.audio())
        .ok_or(Error::Unsupported)?;
    Ok((track, params))
}

/// Length of the music, where the reader counted `origin` frames too many.
fn length(track: &Track, origin: u32) -> Option<u64> {
    track
        .num_frames
        .map(|n| n.saturating_sub(u64::from(origin)))
        .filter(|&n| n > 0)
}

/// What a file is and what it says about itself, without decoding. No decoder is linked for this, neither is
/// libopus, so it is safe Rust throughout. It reads the headers, the tags and, for Ogg, the last pages.
pub fn describe(source: impl Source) -> Result<(Info, Tags), Error> {
    let mut reader = reader(source)?;
    let (track, params) = audio_track(&*reader)?;
    let head = params.extra_data.as_deref().unwrap_or(&[]);
    let codec = codec_of(params.codec);
    let (rate, channels, origin) = match codec {
        Codec::Opus => {
            let head = OpusHead::parse(head)?;
            (OPUS_RATE, head.channels, head.pre_skip)
        }
        _ => (
            params.sample_rate.unwrap_or(0),
            params.channels.as_ref().map_or(0, |c| c.count() as u32),
            0,
        ),
    };
    if rate == 0 || channels == 0 {
        return Err(Error::Damaged);
    }
    let info = Info {
        codec,
        rate,
        channels,
        frames: length(track, origin),
    };
    Ok((info, Tags::collect(reader.metadata())))
}

impl AudioFile {
    pub fn open(source: impl Source + 'static) -> Result<AudioFile, Error> {
        let reader = reader(source)?;
        let (track, params) = audio_track(&*reader)?;
        let decoder = Decoder::from_params(params)?;
        let origin = decoder.delay();
        let info = Info {
            codec: decoder.codec(),
            rate: decoder.rate(),
            channels: decoder.channels(),
            frames: length(track, origin),
        };
        let track = track.id;
        Ok(AudioFile {
            reader,
            decoder,
            track,
            origin: i64::from(origin),
            info,
            pcm: Vec::new(),
            wanted: 0,
            at_end: false,
        })
    }

    pub fn info(&self) -> &Info {
        &self.info
    }

    /// Reads the tags. Call it once, before decoding.
    pub fn tags(&mut self) -> Tags {
        Tags::collect(self.reader.metadata())
    }

    fn next_packet(&mut self) -> Result<Option<Packet>, Error> {
        loop {
            match self.reader.next_packet() {
                Ok(Some(p)) if p.track_id == self.track => return Ok(Some(p)),
                Ok(Some(_)) => {}
                Ok(None) => return Ok(None),
                Err(e) => match Error::from(e) {
                    Error::Io => return Err(Error::Io),
                    // a file cut short ends where its data ends
                    _ => return Ok(None),
                },
            }
        }
    }

    /// Decodes the next piece, some hundred to some thousand frames. `None` is the end of the file. Damaged
    /// packets are skipped.
    pub fn next_chunk(&mut self) -> Result<Option<Chunk<'_>>, Error> {
        if self.at_end {
            return Ok(None);
        }
        let mut bad = 0;
        loop {
            let Some(packet) = self.next_packet()? else {
                return Ok(None);
            };
            self.pcm.clear();
            match self.decoder.decode_trimmed(&packet.as_packet_ref(), &mut self.pcm) {
                Ok(_) => bad = 0,
                Err(_) if bad < MAX_BAD_PACKETS => bad += 1,
                Err(e) => return Err(e),
            }
            let first = packet
                .pts
                .saturating_add(packet.trim_start)
                .get()
                .saturating_sub(self.origin);
            let frames = (self.pcm.len() / OUT_CHANNELS) as i64;
            let skip = self.wanted.saturating_sub(first).clamp(0, frames);
            if skip < frames {
                let start = first.saturating_add(skip).max(0) as u64;
                return Ok(Some(Chunk {
                    start,
                    samples: &self.pcm[skip as usize * OUT_CHANNELS..],
                }));
            }
        }
    }

    /// Jumps: the next chunk starts at `frame`, or a little later when the file is damaged there. A place behind
    /// the end is the end.
    pub fn seek(&mut self, frame: u64) -> Result<(), Error> {
        self.at_end = self.info.frames.is_some_and(|n| frame >= n);
        if self.at_end {
            return Ok(());
        }
        let frame = frame.min(i64::MAX as u64 / 2) as i64;
        let from = (frame + self.origin - i64::from(self.decoder.preroll())).max(0);
        self.reader.seek(
            SeekMode::Accurate,
            SeekTo::Timestamp {
                ts: Timestamp::new(from),
                track_id: self.track,
            },
        )?;
        self.decoder.flush();
        self.wanted = frame;
        Ok(())
    }
}
